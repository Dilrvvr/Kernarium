// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef UML_DEVICE_BLOCK_ANDROID_DISPLAY_EDGES_HPP
#define UML_DEVICE_BLOCK_ANDROID_DISPLAY_EDGES_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace uml::android {

/* The kernel argument that tells an Android guest the shape of its screen's
 * edges at boot: the housing, the strip the home indicator keeps and the
 * corners, as the host would otherwise tell the guest after boot
 * (Andarium/README.md, "The screen area"). Android init imports it as
 * ro.boot.kernarium.edges; android/lineage-24/README.md owns what the guest
 * does with it. Every launcher that offers it sets it itself, so a release's
 * command line may not carry it. */
inline constexpr std::string_view displayEdgesPrefix{
	"androidboot.kernarium.edges="};

/* The value is the request body of the display edges protocol made safe for a
 * command line:
 *
 *   value  = "1/" W "x" H "/" top "/" bottom "/" rt "/" rb "/" pad
 *   top    = "-" | [anchor ":"] x "," y "," w "," h     (anchor c, l or r)
 *   bottom = "-" | w "," h
 *
 * Every number is 1 to 5 ASCII digits, x with an optional leading "-"; leading
 * zeros and "-0" read as the number. W and H are the guest display's pixels at
 * rotation 0, exactly the size the launch gives it, from 1 to 16384. There is
 * no "off" form: a launch that tells nothing carries no argument. The value
 * has no space and no "=" (init splits the command line on both).
 * tests/unit/andarium/fixtures/edges-golden.txt holds the vectors that every
 * reader passes. */
inline constexpr std::size_t displayEdgesMaximumBytes = 80;
/* The longest value of the grammar, which is the most the host composes. */
inline constexpr std::size_t displayEdgesLongestBytes = 70;
inline constexpr std::uint32_t displayEdgesMaximumDimension = 16384;

/* What a reader says of a value, judged in this order: more than
 * displayEdgesMaximumBytes bytes is `size`, whatever they hold; anything that is
 * not the grammar is `syntax`; a W or an H below 1 or above
 * displayEdgesMaximumDimension is `range`. Whether the body suits a display is
 * for the reader that knows the display (the guest's framework). */
enum class DisplayEdgesVerdict : std::uint8_t {
	accepted = 0,
	size = 1,
	syntax = 2,
	range = 3,
};

struct DisplayEdgesCheck {
	DisplayEdgesVerdict verdict = DisplayEdgesVerdict::syntax;
	/* What the value states, for every verdict but size and syntax. */
	std::uint32_t width = 0;
	std::uint32_t height = 0;
	/* "top=<top> bottom=<bottom> rt=<rt> rb=<rb> pad=<pad>" with no leading
	 * zeros, no "-0" and no centre anchor: the bytes the guest hashes into the
	 * shape's digest. Empty for size and syntax. */
	std::string canonicalBody;
};

[[nodiscard]] constexpr std::string_view displayEdgesVerdictName(
	DisplayEdgesVerdict verdict) noexcept
{
	switch (verdict) {
	case DisplayEdgesVerdict::accepted:
		return "accepted";
	case DisplayEdgesVerdict::size:
		return "size";
	case DisplayEdgesVerdict::syntax:
		return "syntax";
	case DisplayEdgesVerdict::range:
		return "range";
	}
	return "syntax";
}

namespace detail {

/* One pass over the value. */
class DisplayEdgesReader {
public:
	explicit DisplayEdgesReader(std::string_view text) noexcept
		: text_(text)
	{
	}

	[[nodiscard]] bool atEnd() const noexcept
	{
		return position_ == text_.size();
	}

	[[nodiscard]] char peek(std::size_t ahead = 0) const noexcept
	{
		return position_ + ahead < text_.size() ? text_[position_ + ahead]
							: '\0';
	}

	[[nodiscard]] bool eat(char expected) noexcept
	{
		if (position_ == text_.size() || text_[position_] != expected)
			return false;
		++position_;
		return true;
	}

	/* 1 to 5 ASCII digits, and an optional leading "-" when `negative`; the
	 * number as a canonical decimal (no leading zeros, "0" for "-0"), and its
	 * value. */
	[[nodiscard]] bool number(bool negative, std::string &canonical,
				  std::uint32_t &value) noexcept
	{
		bool minus = false;
		if (negative && eat('-'))
			minus = true;
		std::size_t digits = 0;
		value = 0;
		while (digits < 5 && position_ < text_.size() &&
		       text_[position_] >= '0' && text_[position_] <= '9') {
			value = value * 10U +
				static_cast<std::uint32_t>(text_[position_] - '0');
			++position_;
			++digits;
		}
		/* A sixth digit is not the grammar, and neither is no digit. */
		if (digits == 0 ||
		    (position_ < text_.size() && text_[position_] >= '0' &&
		     text_[position_] <= '9'))
			return false;
		canonical = (minus && value != 0 ? "-" : "") +
			    std::to_string(value);
		return true;
	}

private:
	std::string_view text_;
	std::size_t position_ = 0;
};

} // namespace detail

/* What `value` is to a reader of the boot form. */
[[nodiscard]] inline DisplayEdgesCheck checkDisplayEdges(std::string_view value)
{
	DisplayEdgesCheck check;
	if (value.size() > displayEdgesMaximumBytes) {
		check.verdict = DisplayEdgesVerdict::size;
		return check;
	}
	detail::DisplayEdgesReader reader{value};
	std::string text;
	std::uint32_t number = 0;
	std::uint32_t width = 0;
	std::uint32_t height = 0;
	std::string body;
	auto syntax = [&check]() {
		check.verdict = DisplayEdgesVerdict::syntax;
		return check;
	};
	if (!reader.eat('1') || !reader.eat('/'))
		return syntax();
	if (!reader.number(false, text, width) || !reader.eat('x') ||
	    !reader.number(false, text, height) || !reader.eat('/'))
		return syntax();
	/* The top piece: "-", or an optional anchor and four numbers. */
	body = "top=";
	if (reader.peek() == '-' && reader.peek(1) == '/') {
		(void)reader.eat('-');
		body += '-';
	} else {
		const char anchor = reader.peek();
		if ((anchor == 'c' || anchor == 'l' || anchor == 'r') &&
		    reader.peek(1) == ':') {
			(void)reader.eat(anchor);
			(void)reader.eat(':');
			if (anchor != 'c') {
				body += anchor;
				body += ':';
			}
		}
		for (unsigned part = 0; part < 4U; ++part) {
			/* Only x may be negative. */
			if (part > 0U && !reader.eat(','))
				return syntax();
			if (!reader.number(part == 0U, text, number))
				return syntax();
			if (part > 0U)
				body += ',';
			body += text;
		}
	}
	if (!reader.eat('/'))
		return syntax();
	/* The band: "-", or two numbers. */
	body += " bottom=";
	if (reader.peek() == '-' && reader.peek(1) == '/') {
		(void)reader.eat('-');
		body += '-';
	} else {
		for (unsigned part = 0; part < 2U; ++part) {
			if (part > 0U && !reader.eat(','))
				return syntax();
			if (!reader.number(false, text, number))
				return syntax();
			if (part > 0U)
				body += ',';
			body += text;
		}
	}
	/* The radii and the padding. */
	static constexpr std::string_view keys[] = {" rt=", " rb=", " pad="};
	for (unsigned index = 0; index < 3U; ++index) {
		if (!reader.eat('/') || !reader.number(false, text, number))
			return syntax();
		body += keys[index];
		body += text;
	}
	if (!reader.atEnd())
		return syntax();
	check.width = width;
	check.height = height;
	check.canonicalBody = std::move(body);
	check.verdict = width >= 1U && width <= displayEdgesMaximumDimension &&
					height >= 1U &&
					height <= displayEdgesMaximumDimension
				? DisplayEdgesVerdict::accepted
				: DisplayEdgesVerdict::range;
	return check;
}

/* The argument a boot carries for the screen's shape, or nothing: a value
 * that is not accepted is never carried, and a recovery boot (its own ramdisk,
 * no Android framework) carries none. `value` is what the launcher or the
 * application states for the boot, empty for nothing. */
[[nodiscard]] inline std::string displayEdgesArgument(std::string_view value,
						      bool recovery)
{
	if (recovery || value.empty() ||
	    checkDisplayEdges(value).verdict != DisplayEdgesVerdict::accepted)
		return {};
	return std::string{displayEdgesPrefix} + std::string{value};
}

} // namespace uml::android

#endif
