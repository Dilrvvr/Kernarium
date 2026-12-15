// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "guest_console.hpp"
#include "guest_console_test_support.hpp"
#include "require.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <system_error>

namespace uml::testing {

/* The wire on the socket pair (protocol 3): a request carries an identifier
 * after its data, and its reply echoes it after its header. */
inline constexpr std::uint32_t taggedVersion = 3U;

struct TaggedRequest final {
	uml::testing::ConsoleRequest request;
	std::uint32_t id;
};

struct TaggedReplyHeader final {
	std::uint32_t error;
	std::uint32_t more;
	std::uint32_t length;
	std::uint32_t id;
};

static_assert(sizeof(TaggedRequest) == 528U && sizeof(TaggedReplyHeader) == 16U);

struct Asked final {
	std::string command;
	std::uint32_t id;
};

/* The guest's end of the run's pair, which the run owns and closes. */
class PairGuest final {
public:
	explicit PairGuest(const ::uml::device::GuestConsoleRun &run)
	{
		const auto argument = run.guest_argument();
		require(argument.has_value(), "the run hands the guest no pair");
		constexpr std::string_view head = "mconsole.fd=";
		require(argument->starts_with(head), *argument);
		const auto [end, error] = std::from_chars(
			argument->data() + head.size(),
			argument->data() + argument->size(), descriptor_);
		require(error == std::errc {} &&
			end == argument->data() + argument->size() &&
			descriptor_ >= 0, *argument);
	}

	[[nodiscard]] int descriptor() const noexcept { return descriptor_; }

	/* What the guest sends once it serves the pair. */
	void greet() const
	{
		require(reply(0U, 0U, "console"));
	}

	/* A reply to the request `id`, as the guest's driver sends it: its
	 * header and the text it counts. */
	[[nodiscard]] bool reply(std::uint32_t id, std::uint32_t error,
		std::string_view text, std::uint32_t more = 0U) const
	{
		std::array<char, sizeof(TaggedReplyHeader) +
			uml::testing::maximumConsoleData> datagram {};
		const TaggedReplyHeader header {error, more,
			static_cast<std::uint32_t>(text.size()), id};
		require(text.size() <= uml::testing::maximumConsoleData);
		std::memcpy(datagram.data(), &header, sizeof(header));
		std::memcpy(datagram.data() + sizeof(header), text.data(),
			text.size());
		const auto size = sizeof(header) + text.size();
		return ::send(descriptor_, datagram.data(), size, 0) ==
			static_cast<ssize_t>(size);
	}

	/* A header that names the request `id` and counts more text than it
	 * carries. */
	void reply_cut_short(std::uint32_t id) const
	{
		const TaggedReplyHeader header {0U, 0U, 100U, id};
		require(::send(descriptor_, &header, sizeof(header), 0) ==
			static_cast<ssize_t>(sizeof(header)));
	}

	/* The next request within `wait`. */
	[[nodiscard]] std::optional<Asked> ask(std::chrono::milliseconds wait) const
	{
		pollfd waiting {descriptor_, POLLIN, 0};
		int ready;
		do {
			ready = ::poll(&waiting, 1, static_cast<int>(wait.count()));
		} while (ready < 0 && errno == EINTR);
		require(ready >= 0);
		require((waiting.revents & POLLNVAL) == 0,
			"the guest's descriptor was closed");
		if ((waiting.revents & POLLIN) == 0)
			return std::nullopt;
		TaggedRequest datagram {};
		const auto received = ::recv(descriptor_, &datagram,
			sizeof(datagram), 0);
		require(received == static_cast<ssize_t>(sizeof(datagram)),
			"a request of another size");
		require(datagram.request.magic == 0xcafebabeU &&
			datagram.request.version == taggedVersion,
			"a request without an identifier");
		return Asked {std::string {datagram.request.data.data(),
				std::min<std::size_t>(datagram.request.length,
					uml::testing::maximumConsoleData)},
			datagram.id};
	}

	/* The next request, which must be `command`. */
	[[nodiscard]] Asked expect(std::string_view command) const
	{
		const auto asked = ask(std::chrono::seconds {10});
		require(asked.has_value(), "the guest heard nothing");
		require(asked->command == command,
			"the guest heard " + asked->command);
		return *asked;
	}

private:
	int descriptor_ {-1};
};

} // namespace uml::testing
