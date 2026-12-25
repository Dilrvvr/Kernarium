// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef UML_DEVICE_BLOCK_KERNEL_COMMAND_LINE_HPP
#define UML_DEVICE_BLOCK_KERNEL_COMMAND_LINE_HPP

/* How the launchers read a kernel command line for the words a launcher sets
 * itself: one rule for every launcher, the Android launchers' prefix checks
 * and the release's command-line file, so that no spelling gets past one
 * reader that another refuses. Header-only, for the launchers that link no
 * Android library. */

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace uml::android {

/* The ASCII white space that ends a word: space, tab, newline, carriage
 * return, vertical tab and form feed. The kernel's own parser ends a word at
 * every one of them (isspace), and UML joins the arguments of a launch with
 * spaces, so a word that any reader could see is one here. */
inline constexpr std::string_view commandLineSeparators{" \t\n\r\v\f"};

[[nodiscard]] constexpr bool isCommandLineSeparator(char character) noexcept
{
	return commandLineSeparators.find(character) != std::string_view::npos;
}

/* `text` without its quote characters (`"` and `'`), which Android's
 * command-line reader removes before it looks at an argument: a word written
 * `"androidboot.serialno=x"` sets a serial number like the plain one. */
[[nodiscard]] inline std::string withoutQuotes(std::string_view text)
{
	std::string plain;
	plain.reserve(text.size());
	for (const char character : text)
		if (character != '"' && character != '\'')
			plain.push_back(character);
	return plain;
}

/* Whether `word`, quotes removed, is one the launcher sets itself: it starts
 * with `prefix`, or `prefix` ends in `=` and the word is that key with no
 * value. Android's init reads a bare key as an empty property and keeps the
 * first word of a key, so a bare key ahead of the launcher's own word would
 * shadow it. */
[[nodiscard]] inline bool namesPrefix(std::string_view word,
				      std::string_view prefix)
{
	if (word.starts_with(prefix))
		return true;
	return prefix.ends_with('=') &&
	       word == prefix.substr(0, prefix.size() - 1);
}

/* Whether a word of `text` (words end at commandLineSeparators), quotes
 * removed, starts with `prefix`, or is that key with no value when `prefix`
 * ends in `=`. A launcher argument that carries a word of the arguments it
 * sets itself must be refused whole, the compound `quiet androidboot.serialno=x`
 * included, because UML joins its arguments with spaces. */
[[nodiscard]] inline bool carriesPrefix(std::string_view text,
					std::string_view prefix)
{
	std::size_t cursor = 0;
	while (cursor < text.size()) {
		const auto begin =
			text.find_first_not_of(commandLineSeparators, cursor);
		if (begin == std::string_view::npos)
			break;
		const auto end = std::min(
			text.find_first_of(commandLineSeparators, begin),
			text.size());
		if (namesPrefix(withoutQuotes(text.substr(begin, end - begin)),
				prefix))
			return true;
		cursor = end;
	}
	return false;
}

/* Whether `key` appears in `text` once its quotes are removed, in a word or
 * across the start of one: the stricter reading for a launcher that takes no
 * word of the key at all, however it is written (`androidboot."kernarium".x`
 * names the property as the plain spelling does). */
[[nodiscard]] inline bool mentionsKey(std::string_view text,
				      std::string_view key)
{
	return withoutQuotes(text).find(key) != std::string::npos;
}

} // namespace uml::android

#endif
