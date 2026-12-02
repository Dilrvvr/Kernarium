// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/aot_selection.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>

/* The line a start writes to stderr about the ahead-of-time blob, and the
 * comparison it explains (docs/architecture.md, "Ahead-of-time code"). The
 * blob runs only with the release it was made from, and a start that does not
 * enter it says so with the reason, so that a measurement never runs for hours
 * without the thing it measures. The pieces here take every fact as an
 * argument, so a test states each reason without a blob that has it. */
namespace uml::cpu::arm64::aot::start_line {

/* Whether the manifest digest a blob names is one the booted release has: its
 * own, or, for a staged proof, the one it was staged from. */
[[nodiscard]] inline bool manifest_matches(const ::uml::cpu::AotRelease &blob,
	const ::uml::cpu::AotRelease &booted) noexcept
{
	return blob.manifest_sha256 == booted.manifest_sha256 ||
		(booted.has_as_built &&
		 blob.manifest_sha256 == booted.as_built_manifest_sha256);
}

/* Whether a blob that names `blob` was made from the release `booted` names:
 * the ID and the system digest are the same, the manifest digest is one the
 * release has, and the blob names an ID at all. */
[[nodiscard]] inline bool made_from(const ::uml::cpu::AotRelease &blob,
	const ::uml::cpu::AotRelease &booted) noexcept
{
	return !blob.id.empty() && blob.id == booted.id &&
		manifest_matches(blob, booted) &&
		blob.system_sha256 == booted.system_sha256;
}

/* The reasons a blob that is present is not entered. */
enum class NotEntered : unsigned {
	/* `off`, as the launch states it. */
	launch_off,
	/* `off`, because the launch itself turned it off (its own reason is
	 * given). */
	forced_off,
	environment_off,
	not_valid,
	no_release,
	another_release,
	/* The session ran without it and keeps doing so. */
	session_off,
};

/* What a start knows when it takes its decision. */
struct Facts final {
	::uml::cpu::AotSelection selection{::uml::cpu::AotSelection::automatic};
	/* The launch's reason for passing `off` where the person did not. */
	std::string_view forced_off;
	/* DARWIN_UML_AOT=0. */
	bool environment_off{};
	/* The blob's layout is sound and the host runs it. */
	bool valid{};
	/* The release the blob names; used only when `valid`. */
	::uml::cpu::AotRelease blob;
	/* The release the launch states, if it states one. */
	const ::uml::cpu::AotRelease *booted{};
};

/* The first reason the blob is not entered, for a start that does not enter
 * it: the launch's `off`, the environment (under `automatic`), the blob, the
 * launch's silence, the release; and when none of them, the session's own
 * earlier choice. */
[[nodiscard]] inline NotEntered why_not(const Facts &facts) noexcept
{
	using ::uml::cpu::AotSelection;
	if (facts.selection == AotSelection::off)
		return facts.forced_off.empty() ? NotEntered::launch_off :
						  NotEntered::forced_off;
	if (facts.selection == AotSelection::automatic && facts.environment_off)
		return NotEntered::environment_off;
	if (!facts.valid)
		return NotEntered::not_valid;
	if (facts.booted == nullptr)
		return NotEntered::no_release;
	if (!made_from(facts.blob, *facts.booted))
		return NotEntered::another_release;
	return NotEntered::session_off;
}

/* One line, in a fixed buffer: select() is noexcept, and the line is written
 * once from a start that has not begun its guest. It carries the release ID
 * and the first 12 hex digits of the two digests (public values of the
 * release's own files), and no path. */
class Line final {
public:
	Line() noexcept { text("Darwin AOT: "); }

	void text(std::string_view part) noexcept
	{
		for (const char character : part)
			put(character);
	}

	/* A release ID as a manifest may name one: lower case letters, digits,
	 * '.', '_' and '-'; anything else shows as '?'. */
	void id(std::string_view value) noexcept
	{
		for (const char character : value) {
			const bool plain = (character >= 'a' && character <= 'z') ||
				(character >= '0' && character <= '9') ||
				character == '.' || character == '_' || character == '-';
			put(plain ? character : '?');
		}
	}

	void digest(const std::array<std::uint8_t, 32> &value) noexcept
	{
		static constexpr char digits[] = "0123456789abcdef";
		for (std::size_t index = 0; index < 6; ++index) {
			put(digits[value[index] >> 4U]);
			put(digits[value[index] & 15U]);
		}
	}

	void number(std::uint64_t value) noexcept
	{
		char digits[20];
		std::size_t count = 0;
		do {
			digits[count++] = static_cast<char>('0' + value % 10U);
			value /= 10U;
		} while (value != 0);
		while (count != 0)
			put(digits[--count]);
	}

	/* The line so far, with its end. */
	[[nodiscard]] std::string_view view() noexcept
	{
		buffer_[used_] = '\n';
		return {buffer_, used_ + 1};
	}

	void emit() noexcept
	{
		const auto text = view();
		std::fwrite(text.data(), 1, text.size(), stderr);
	}

private:
	void put(char character) noexcept
	{
		/* The last byte is kept for the line's end. */
		if (used_ + 1 < sizeof(buffer_))
			buffer_[used_++] = character;
	}

	char buffer_[768];
	std::size_t used_{};
};

/* "Darwin AOT: entered release <ID> (blob <n> bytes, <n> libraries)". */
inline void say_entered(Line &line, std::string_view id,
	std::uint64_t blob_bytes, std::uint64_t libraries) noexcept
{
	line.text("entered release ");
	line.id(id);
	line.text(" (blob ");
	line.number(blob_bytes);
	line.text(" bytes, ");
	line.number(libraries);
	line.text(" libraries)");
}

/* "Darwin AOT: not entered: <reason>". Every part of the release that
 * differs is named, so a mismatch in the manifest digest alone reads as that
 * alone. `refused` is a launch that insists on the component, which does
 * not start. */
inline void say_not_entered(Line &line, const Facts &facts,
	bool refused = false) noexcept
{
	line.text("not entered: ");
	switch (why_not(facts)) {
	case NotEntered::launch_off:
		line.text("turned off by the launch setting");
		break;
	case NotEntered::forced_off:
		line.text("turned off for this launch: ");
		line.text(facts.forced_off);
		break;
	case NotEntered::environment_off:
		line.text("turned off by DARWIN_UML_AOT=0");
		break;
	case NotEntered::not_valid:
		line.text("the blob is not valid");
		break;
	case NotEntered::no_release:
		line.text("the launch states no release");
		break;
	case NotEntered::session_off:
		line.text("this session already runs without it");
		break;
	case NotEntered::another_release: {
		const auto &own = facts.blob;
		const auto &booted = *facts.booted;
		bool first = true;
		const auto part = [&](std::string_view name) {
			if (!first)
				line.text("; ");
			line.text(name);
			first = false;
		};
		if (own.id != booted.id) {
			part("release ID differs (blob ");
			line.id(own.id);
			line.text(", booted ");
			line.id(booted.id);
			line.text(")");
		}
		if (!manifest_matches(own, booted)) {
			part("manifest digest differs (blob ");
			line.digest(own.manifest_sha256);
			line.text(", booted ");
			line.digest(booted.manifest_sha256);
			if (booted.has_as_built) {
				line.text(" or ");
				line.digest(booted.as_built_manifest_sha256);
			}
			line.text(")");
		}
		if (own.system_sha256 != booted.system_sha256) {
			part("system digest differs (blob ");
			line.digest(own.system_sha256);
			line.text(", booted ");
			line.digest(booted.system_sha256);
			line.text(")");
		}
		if (first)
			line.text("the blob names no release");
		break;
	}
	}
	if (refused)
		line.text("; the launch asked for it and does not start");
}

} // namespace uml::cpu::arm64::aot::start_line
